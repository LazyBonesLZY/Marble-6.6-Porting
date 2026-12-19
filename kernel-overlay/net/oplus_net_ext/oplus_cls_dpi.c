// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus TC classifier "dpi" adapted for Linux 6.6 tcf_proto_ops API.
 */

#include <linux/idr.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <net/pkt_cls.h>
#include <net/rtnetlink.h>

#include "oplus_data_module.h"

enum {
	TCA_DPI_UNSPEC,
	TCA_DPI_ACT,
	TCA_DPI_POLICE,
	TCA_DPI_TYPE,
	TCA_DPI_ID,
	TCA_DPI_MARK,
	TCA_DPI_CLASSID,
	TCA_DPI_PAD,
	__TCA_DPI_MAX,
};
#define TCA_DPI_MAX (__TCA_DPI_MAX - 1)

struct cls_dpi_head {
	struct list_head plist;
	struct idr handle_idr;
	struct rcu_head rcu;
};

struct cls_dpi_data {
	struct list_head link;
	struct tcf_result res;
	struct tcf_exts exts;
	struct tcf_proto *tp;
	struct rcu_work rwork;
	u32 handle;
	u32 type;
	u64 dpi_id;
	u32 mark;
};

static const struct nla_policy dpi_policy[TCA_DPI_MAX + 1] = {
	[TCA_DPI_TYPE]		= { .type = NLA_U32 },
	[TCA_DPI_ID]		= { .type = NLA_U64 },
	[TCA_DPI_MARK]		= { .type = NLA_U32 },
	[TCA_DPI_CLASSID]	= { .type = NLA_U32 },
};

static void __cls_dpi_delete_data(struct cls_dpi_data *pdata, bool put_net)
{
	tcf_exts_destroy(&pdata->exts);
	if (put_net)
		tcf_exts_put_net(&pdata->exts);
	kfree(pdata);
}

static void cls_dpi_delete_work(struct work_struct *work)
{
	struct cls_dpi_data *pdata = container_of(to_rcu_work(work),
						  struct cls_dpi_data, rwork);

	rtnl_lock();
	__cls_dpi_delete_data(pdata, true);
	rtnl_unlock();
}

static void __cls_dpi_delete(struct tcf_proto *tp, struct cls_dpi_data *prog)
{
	struct cls_dpi_head *head = rtnl_dereference(tp->root);

	idr_remove(&head->handle_idr, prog->handle);
	list_del_rcu(&prog->link);
	tcf_unbind_filter(tp, &prog->res);
	if (tcf_exts_get_net(&prog->exts)) {
		tcf_queue_work(&prog->rwork, cls_dpi_delete_work);
	} else {
		synchronize_rcu();
		__cls_dpi_delete_data(prog, false);
	}
}

static u64 dpi_type_mask(u32 type)
{
	switch (type) {
	case DPI_TYPE_UID:
		return DPI_ID_UID_MASK;
	case DPI_TYPE_APP:
		return DPI_ID_APP_MASK;
	case DPI_TYPE_FUNC:
		return DPI_ID_FUNC_MASK;
	case DPI_TYPE_STREAM:
		return DPI_IP_STREAM_MASK;
	default:
		return 0;
	}
}

static bool match_skb_dpi(struct sk_buff *skb, bool ingress,
			  struct cls_dpi_data *pdata)
{
	u64 mask = dpi_type_mask(pdata->type);
	u64 dpi_id;

	if (!mask)
		return false;
	dpi_id = oplus_dpi_get_skb_id(skb, ingress ? 0 : 1, ingress ? 1 : 0);
	if (!dpi_id)
		return false;
	if ((dpi_id & mask) == pdata->dpi_id) {
		if (pdata->mark)
			skb->mark |= pdata->mark;
		return true;
	}
	return false;
}

static int cls_dpi_classify(struct sk_buff *skb, const struct tcf_proto *tp,
			    struct tcf_result *res)
{
	struct cls_dpi_head *head = rcu_dereference_bh(tp->root);
	bool at_ingress = skb_at_tc_ingress(skb);
	struct cls_dpi_data *pdata;
	int ret = -1;

	if (!head)
		return -1;

	rcu_read_lock();
	list_for_each_entry_rcu(pdata, &head->plist, link) {
		bool matched;

		if (at_ingress && skb->mac_len &&
		    skb->data - skb->mac_len >= skb->head) {
			__skb_push(skb, skb->mac_len);
			matched = match_skb_dpi(skb, true, pdata);
			__skb_pull(skb, skb->mac_len);
		} else {
			matched = match_skb_dpi(skb, at_ingress, pdata);
		}
		if (!matched)
			continue;
		if (pdata->res.classid) {
			res->class = 0;
			res->classid = pdata->res.classid;
		}
		ret = tcf_exts_exec(skb, &pdata->exts, res);
		if (ret < 0)
			continue;
		break;
	}
	rcu_read_unlock();
	return ret;
}

static int cls_dpi_init(struct tcf_proto *tp)
{
	struct cls_dpi_head *head;

	head = kzalloc(sizeof(*head), GFP_KERNEL);
	if (!head)
		return -ENOBUFS;
	INIT_LIST_HEAD_RCU(&head->plist);
	idr_init(&head->handle_idr);
	rcu_assign_pointer(tp->root, head);
	return 0;
}

static void cls_dpi_destroy(struct tcf_proto *tp, bool rtnl_held,
			    struct netlink_ext_ack *extack)
{
	struct cls_dpi_head *head = rtnl_dereference(tp->root);
	struct cls_dpi_data *prog, *tmp;

	if (!head)
		return;
	list_for_each_entry_safe(prog, tmp, &head->plist, link)
		__cls_dpi_delete(tp, prog);
	idr_destroy(&head->handle_idr);
	kfree_rcu(head, rcu);
}

static void *cls_dpi_get(struct tcf_proto *tp, u32 handle)
{
	struct cls_dpi_head *head = rtnl_dereference(tp->root);
	struct cls_dpi_data *data;

	if (!head)
		return NULL;
	list_for_each_entry(data, &head->plist, link) {
		if (data->handle == handle)
			return data;
	}
	return NULL;
}

static int cls_dpi_set_params(struct net *net, struct tcf_proto *tp,
			      struct cls_dpi_data *pdata, unsigned long base,
			      struct nlattr **tb, struct nlattr *est,
			      u32 flags, struct netlink_ext_ack *extack)
{
	u64 mask;
	int ret;

	ret = tcf_exts_validate(net, tp, tb, est, &pdata->exts, flags, extack);
	if (ret < 0)
		return ret;
	if (tb[TCA_DPI_TYPE])
		pdata->type = nla_get_u32(tb[TCA_DPI_TYPE]);
	if (tb[TCA_DPI_ID])
		pdata->dpi_id = nla_get_u64(tb[TCA_DPI_ID]);
	if (tb[TCA_DPI_MARK])
		pdata->mark = nla_get_u32(tb[TCA_DPI_MARK]);

	mask = dpi_type_mask(pdata->type);
	if (!mask || (pdata->dpi_id & mask) != pdata->dpi_id)
		return -EINVAL;
	if (pdata->mark & ~LIMIT_REDIRECT_MARK_MASK)
		return -EINVAL;

	if (tb[TCA_DPI_CLASSID]) {
		pdata->res.classid = nla_get_u32(tb[TCA_DPI_CLASSID]);
		tcf_bind_filter(tp, &pdata->res, base);
	}
	return 0;
}

static int cls_dpi_change(struct net *net, struct sk_buff *in_skb,
			  struct tcf_proto *tp, unsigned long base, u32 handle,
			  struct nlattr **tca, void **arg, u32 flags,
			  struct netlink_ext_ack *extack)
{
	struct nlattr *tb[TCA_DPI_MAX + 1];
	struct cls_dpi_head *head = rtnl_dereference(tp->root);
	struct cls_dpi_data *old = *arg;
	struct cls_dpi_data *new_data;
	int ret;

	if (!head || !tca[TCA_OPTIONS])
		return -EINVAL;

	ret = nla_parse_nested_deprecated(tb, TCA_DPI_MAX, tca[TCA_OPTIONS],
					  dpi_policy, extack);
	if (ret < 0)
		return ret;

	new_data = kzalloc(sizeof(*new_data), GFP_KERNEL);
	if (!new_data)
		return -ENOBUFS;

	ret = tcf_exts_init(&new_data->exts, net, TCA_DPI_ACT, TCA_DPI_POLICE);
	if (ret < 0)
		goto err_free;

	if (old && handle && old->handle != handle) {
		ret = -EINVAL;
		goto err_exts;
	}
	if (old && !handle)
		handle = old->handle;
	if (!handle) {
		handle = 1;
		ret = idr_alloc_u32(&head->handle_idr, new_data, &handle,
				    INT_MAX, GFP_KERNEL);
	} else if (!old) {
		ret = idr_alloc_u32(&head->handle_idr, new_data, &handle,
				    handle, GFP_KERNEL);
	}
	if (ret)
		goto err_exts;
	new_data->handle = handle;
	new_data->tp = tp;

	ret = cls_dpi_set_params(net, tp, new_data, base, tb, tca[TCA_RATE],
				 flags, extack);
	if (ret < 0)
		goto err_idr;

	if (old) {
		idr_replace(&head->handle_idr, new_data, handle);
		list_replace_rcu(&old->link, &new_data->link);
		tcf_unbind_filter(tp, &old->res);
		if (tcf_exts_get_net(&old->exts)) {
			tcf_queue_work(&old->rwork, cls_dpi_delete_work);
		} else {
			synchronize_rcu();
			__cls_dpi_delete_data(old, false);
		}
	} else {
		list_add_rcu(&new_data->link, &head->plist);
	}
	*arg = new_data;
	return 0;

err_idr:
	if (!old)
		idr_remove(&head->handle_idr, new_data->handle);
err_exts:
	tcf_exts_destroy(&new_data->exts);
err_free:
	kfree(new_data);
	return ret;
}

static int cls_dpi_delete(struct tcf_proto *tp, void *arg, bool *last,
			  bool rtnl_held, struct netlink_ext_ack *extack)
{
	struct cls_dpi_head *head = rtnl_dereference(tp->root);

	if (!arg)
		return -EINVAL;
	__cls_dpi_delete(tp, arg);
	*last = list_empty(&head->plist);
	return 0;
}

static void cls_dpi_walk(struct tcf_proto *tp, struct tcf_walker *arg,
			 bool rtnl_held)
{
	struct cls_dpi_head *head = rtnl_dereference(tp->root);
	struct cls_dpi_data *prog;

	if (!head)
		return;
	list_for_each_entry(prog, &head->plist, link) {
		if (arg->count < arg->skip)
			goto skip;
		if (arg->fn(tp, prog, arg) < 0) {
			arg->stop = 1;
			break;
		}
skip:
		arg->count++;
	}
}

static int cls_dpi_dump(struct net *net, struct tcf_proto *tp, void *fh,
			struct sk_buff *skb, struct tcmsg *tm, bool rtnl_held)
{
	struct cls_dpi_data *prog = fh;
	struct nlattr *nest;

	if (!prog)
		return skb->len;

	tm->tcm_handle = prog->handle;
	nest = nla_nest_start(skb, TCA_OPTIONS);
	if (!nest)
		return -EMSGSIZE;
	if (prog->res.classid &&
	    nla_put_u32(skb, TCA_DPI_CLASSID, prog->res.classid))
		goto fail;
	if (nla_put_u32(skb, TCA_DPI_TYPE, prog->type))
		goto fail;
	if (nla_put_u64_64bit(skb, TCA_DPI_ID, prog->dpi_id, TCA_DPI_PAD))
		goto fail;
	if (nla_put_u32(skb, TCA_DPI_MARK, prog->mark))
		goto fail;
	if (tcf_exts_dump(skb, &prog->exts) < 0)
		goto fail;
	nla_nest_end(skb, nest);
	if (tcf_exts_dump_stats(skb, &prog->exts) < 0)
		goto fail;
	return skb->len;

fail:
	nla_nest_cancel(skb, nest);
	return -EMSGSIZE;
}

static void cls_dpi_bind_class(void *fh, u32 classid, unsigned long cl,
			       void *q, unsigned long base)
{
	struct cls_dpi_data *prog = fh;

	if (prog && prog->res.classid == classid) {
		if (cl)
			__tcf_bind_filter(q, &prog->res, base);
		else
			__tcf_unbind_filter(q, &prog->res);
	}
}

static struct tcf_proto_ops cls_dpi_ops __read_mostly = {
	.kind = "dpi",
	.owner = THIS_MODULE,
	.classify = cls_dpi_classify,
	.init = cls_dpi_init,
	.destroy = cls_dpi_destroy,
	.get = cls_dpi_get,
	.change = cls_dpi_change,
	.delete = cls_dpi_delete,
	.walk = cls_dpi_walk,
	.dump = cls_dpi_dump,
	.bind_class = cls_dpi_bind_class,
};

int oplus_cls_dpi_init(void)
{
	return register_tcf_proto_ops(&cls_dpi_ops);
}

void oplus_cls_dpi_exit(void)
{
	unregister_tcf_proto_ops(&cls_dpi_ops);
}
